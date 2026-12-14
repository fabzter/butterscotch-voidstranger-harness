// P1b Phase 0 Task 2 — real donor slice round-trip spike.
//
// Spawns the Release engine binary as a child process replaying the mid-battle
// corpus route to frame 996 with --spike-graph-dump, then verifies the dumped
// graph bytes in-process: decode, re-encode byte equality, digest parity,
// refcount validity, and non-zero arrays/structs/methods/grids coverage.
//
// The test is a harness, not a weakened oracle: if the engine cannot encode
// the live donor slice (builtin methods, non-detached structs, weak-only
// ownership), the dump file never appears and this test fails hard. That
// failure is the M0 stop evidence and must be reported, not patched around.

#include "snapshot/spike_graph.h"

#include "gml_array.h"
#include "gml_method.h"
#include "input_recording.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "spatial_grid.h"
#include "utils.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// gml_array.c/instance.c use the engine logging facade; tests provide the
// platform sink normally supplied by the CLI backend.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

// data_win.c is intentionally outside this host-test link closure. The codec
// still constructs real GMLArrays; this is the exact version ordering helper
// implementation needed by GMLArray_create.
bool DataWin_isVersionAtLeast(const DataWin* dw, uint32_t major, uint32_t minor, uint32_t release, uint32_t build) {
    const DetectedFormat* f = &dw->detectedFormat;
    if (f->major != major) return f->major > major;
    if (f->minor != minor) return f->minor > minor;
    if (f->release != release) return f->release > release;
    return f->build >= build;
}

// PHYSICS_SOURCES is linked whole because instance.c calls
// PhysicsEngine_destroyBody. No physics world is ever stepped in this harness,
// so the runner/event callbacks reachable only from live physics simulation
// are inert link-closure stubs here.
void Runner_executeEventFromObject(Runner* runner, Instance* instance, Instance* other, int32_t startObjectIndex, int32_t eventType, int32_t eventSubtype) {
    (void) runner;
    (void) instance;
    (void) other;
    (void) startObjectIndex;
    (void) eventType;
    (void) eventSubtype;
}

void SpatialGrid_markInstanceAsDirty(SpatialGrid* grid, Instance* instance) {
    (void) grid;
    (void) instance;
}

#ifndef SPIKE_ENGINE_BIN
#error "SPIKE_ENGINE_BIN must be defined by CMake"
#endif
#ifndef SPIKE_DONOR_DIR
#error "SPIKE_DONOR_DIR must be defined by CMake"
#endif
#ifndef SPIKE_INPUTS
#error "SPIKE_INPUTS must be defined by CMake"
#endif
#ifndef SPIKE_TIMELOG
#error "SPIKE_TIMELOG must be defined by CMake"
#endif
#ifndef SPIKE_DUMP_PATH
#error "SPIKE_DUMP_PATH must be defined by CMake"
#endif
#ifndef SPIKE_RUN_LOG
#error "SPIKE_RUN_LOG must be defined by CMake"
#endif

#define SPIKE_DUMP_FRAME 996
#define SPIKE_CHILD_TIMEOUT_SECONDS 240

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

static bool fileExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool mkdirOneIfMissing(const char* path, mode_t mode) {
    if (mkdir(path, mode) == 0) return true;
    if (errno != EEXIST) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// mkdir -p for the test-owned output tree. out/ is gitignored, so a clean
// checkout often has no parent directory at all; a single mkdir would fail
// ENOENT and the old harness then silently reused that broken state.
static bool mkdirRecursive(const char* path, mode_t mode) {
    if (path == nullptr) return false;
    size_t length = strlen(path);
    if (length == 0 || length >= 4096) return false;
    char copy[4096];
    memcpy(copy, path, length + 1);
    while (length > 1 && copy[length - 1] == '/') {
        copy[--length] = '\0';
    }
    for (char* cursor = copy + 1; *cursor != '\0'; cursor++) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (!mkdirOneIfMissing(copy, mode)) return false;
        *cursor = '/';
    }
    return mkdirOneIfMissing(copy, mode);
}

static bool readU32LEFile(FILE* file, uint32_t* out) {
    uint8_t bytes[4];
    if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) return false;
    *out = (uint32_t) bytes[0] |
        ((uint32_t) bytes[1] << 8) |
        ((uint32_t) bytes[2] << 16) |
        ((uint32_t) bytes[3] << 24);
    return true;
}

static int32_t u32AsI32(uint32_t value) {
    int32_t result = 0;
    memcpy(&result, &value, sizeof(result));
    return result;
}

static bool readDataWinString(FILE* file, uint32_t offset, char* out, size_t capacity) {
    if (offset == 0 || capacity == 0) return false;
    if (fseek(file, (long) offset, SEEK_SET) != 0) return false;
    size_t length = 0;
    while (length + 1 < capacity) {
        int c = fgetc(file);
        if (c == EOF) return false;
        if (c == 0) {
            out[length] = '\0';
            return true;
        }
        out[length++] = (char) c;
    }
    return false;
}

// Minimal donor VARI probe. The graph codec stores numeric varIDs, not names;
// the oracle resolves ds_player_info from data.win instead of baking in a
// magic 42. String references in data.win are absolute file offsets, so the
// probe does not need the full engine DataWin parser or the STRG chunk table.
static bool resolveDsPlayerInfoVarId(const char* dataWinPath, int32_t* outVarId, int32_t* outInstanceType) {
    FILE* file = fopen(dataWinPath, "rb");
    if (file == nullptr) return false;

    char magic[4];
    uint32_t formLength = 0;
    bool valid = fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
        memcmp(magic, "FORM", 4) == 0 && readU32LEFile(file, &formLength);
    int matches = 0;

    while (valid) {
        char chunkName[4];
        if (fread(chunkName, 1, sizeof(chunkName), file) != sizeof(chunkName)) break;
        uint32_t chunkLength = 0;
        if (!readU32LEFile(file, &chunkLength)) break;
        long chunkDataStart = ftell(file);
        if (chunkDataStart < 0) break;

        if (memcmp(chunkName, "VARI", 4) == 0 && chunkLength >= 12) {
            uint32_t ignored = 0;
            if (!readU32LEFile(file, &ignored) || !readU32LEFile(file, &ignored) || !readU32LEFile(file, &ignored)) break;
            uint32_t entryCount = (chunkLength - 12) / 20;
            for (uint32_t entryIndex = 0; entryIndex < entryCount; entryIndex++) {
                uint32_t stringOffset = 0;
                uint32_t rawInstanceType = 0;
                uint32_t rawVarId = 0;
                uint32_t occurrences = 0;
                uint32_t firstAddress = 0;
                if (!readU32LEFile(file, &stringOffset) ||
                    !readU32LEFile(file, &rawInstanceType) ||
                    !readU32LEFile(file, &rawVarId) ||
                    !readU32LEFile(file, &occurrences) ||
                    !readU32LEFile(file, &firstAddress)) {
                    valid = false;
                    break;
                }
                (void) occurrences;
                (void) firstAddress;
                long nextEntry = ftell(file);
                char name[256];
                if (readDataWinString(file, stringOffset, name, sizeof(name)) && strcmp(name, "ds_player_info") == 0) {
                    matches++;
                    *outVarId = u32AsI32(rawVarId);
                    *outInstanceType = u32AsI32(rawInstanceType);
                }
                if (nextEntry < 0 || fseek(file, nextEntry, SEEK_SET) != 0) {
                    valid = false;
                    break;
                }
            }
        }

        if (!valid || fseek(file, chunkDataStart + (long) chunkLength, SEEK_SET) != 0) break;
    }

    fclose(file);
    return valid && matches == 1;
}

static uint8_t* readWholeFile(const char* path, size_t* outLength) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length < 0) {
        fclose(file);
        return nullptr;
    }
    uint8_t* bytes = (uint8_t*) malloc((size_t) length + 1);
    if (bytes == nullptr) {
        fclose(file);
        return nullptr;
    }
    size_t read = fread(bytes, 1, (size_t) length, file);
    fclose(file);
    if (read != (size_t) length) {
        free(bytes);
        return nullptr;
    }
    bytes[length] = 0;
    *outLength = (size_t) length;
    return bytes;
}

// ===[ Child process spawn ]===

// Runs the Release engine replaying the mid-battle corpus route. Returns the
// child exit code, or -1 on spawn failure / timeout. stdout+stderr of the
// child are captured to SPIKE_RUN_LOG for digest cross-checking and triage.

// Scans a run log for a needle; used to pin that hermetic save-area reads
// never hid donor-faithful data during the lane (the positive-list splice is
// load-bearing, not decorative).
static bool logContains(const char* path, const char* needle) {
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

static int spawnEngineDump(const char* saveFolder) {
    unlink(SPIKE_RUN_LOG);
    int logFd = open(SPIKE_RUN_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (logFd < 0) {
        fprintf(stderr, "FAIL: cannot open run log '%s': %s\n", SPIKE_RUN_LOG, strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(logFd);
        return -1;
    }
    if (pid == 0) {
        // Child: donor cwd, output captured to the run log.
        dup2(logFd, STDOUT_FILENO);
        dup2(logFd, STDERR_FILENO);
        if (chdir(SPIKE_DONOR_DIR) != 0) _exit(127);
        char frameArg[16];
        snprintf(frameArg, sizeof(frameArg), "%d", SPIKE_DUMP_FRAME);
        char* const argv[] = {
            (char*) SPIKE_ENGINE_BIN,
            (char*) "data.win",
            (char*) "--playback-inputs", (char*) SPIKE_INPUTS,
            (char*) "--time-log", (char*) SPIKE_TIMELOG,
            (char*) "--headless",
            (char*) "--seed", (char*) "1337",
            (char*) "--test-legacy-debug-keys",
            (char*) "--exit-at-frame", frameArg,
            (char*) "--spike-graph-dump", (char*) SPIKE_DUMP_PATH,
            (char*) "--spike-graph-dump-frame", frameArg,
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
        execv(SPIKE_ENGINE_BIN, argv);
        _exit(127);
    }

    close(logFd);

    int status = 0;
    int64_t waitedMs = 0;
    while (true) {
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) break;
        if (result < 0) return -1;
        if (waitedMs >= SPIKE_CHILD_TIMEOUT_SECONDS * 1000) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            fprintf(stderr, "FAIL: engine child timed out after %d seconds\n", SPIKE_CHILD_TIMEOUT_SECONDS);
            return -1;
        }
        usleep(20000);
        waitedMs += 20;
    }
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

// ===[ Decoded-graph verification ]===

typedef struct {
    const void** seen;
    const void** syntheticArrays;
    int32_t arrayCount;
    int32_t donorArrayCount;
    int32_t methodCount;
    int32_t structCount;
    int32_t nonPositiveRefcounts;
} GraphWalkStats;

static bool walkSeen(const void** seen, const void* ptr) {
    repeat(arrlen(seen), i) {
        if (seen[i] == ptr) return true;
    }
    return false;
}

static void walkValue(RValue value, GraphWalkStats* stats);

static void walkArray(GMLArray* arr, GraphWalkStats* stats) {
    if (arr == nullptr) return;
    if (arr->refCount <= 0) stats->nonPositiveRefcounts++;
    if (walkSeen(stats->seen, arr)) return;
    arrput(stats->seen, (const void*) arr);
    stats->arrayCount++;
    if (!walkSeen(stats->syntheticArrays, arr)) stats->donorArrayCount++;
    if (arr->type == GML_LEGACY_ARRAY) {
        repeat(arr->legacy.rowCount, rowIndex) {
            GMLArrayRow* row = &arr->legacy.rows[rowIndex];
            repeat(row->length, columnIndex) {
                walkValue(row->data[columnIndex], stats);
            }
        }
    } else {
        repeat(arr->modern.length, index) {
            walkValue(arr->modern.data[index], stats);
        }
    }
}

static void walkStruct(Instance* inst, GraphWalkStats* stats) {
    if (inst == nullptr) return;
    if (inst->refCount <= 0) stats->nonPositiveRefcounts++;
    if (walkSeen(stats->seen, inst)) return;
    arrput(stats->seen, (const void*) inst);
    stats->structCount++;
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t entryIndex = 0; entryIndex < inst->selfVars.capacity; entryIndex++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                walkValue(entry->value, stats);
            }
        }
    }
}

static void walkValue(RValue value, GraphWalkStats* stats) {
    if (value.type == RVALUE_ARRAY) {
        walkArray(value.array, stats);
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value.type == RVALUE_METHOD) {
        GMLMethod* method = value.method;
        if (method == nullptr) return;
        if (method->refCount <= 0) stats->nonPositiveRefcounts++;
        if (walkSeen(stats->seen, method)) return;
        arrput(stats->seen, (const void*) method);
        stats->methodCount++;
#endif
    } else if (value.type == RVALUE_STRUCT) {
        walkStruct(value.structInst, stats);
    }
}

typedef struct {
    int32_t instanceCount;
    int32_t totalSelfVarPairs;
    int32_t staticPairCount;
    int32_t gridSlotCount;
    int32_t liveGridCount;
    int32_t dsPlayerInfoOccurrences;
    int32_t dsPlayerInfoGridId;
    int32_t dsPlayerInfoInstanceId;
    int32_t dsPlayerInfoObjectIndex;
    bool globalDsPlayerInfoPresent;
    int32_t globalDsPlayerInfoGridId;
    int32_t playerInfoGridSlot;
    int32_t playerInfoPayloadSlots;
    int32_t playerInfoDefinedPayloads;
    int32_t playerInfoNonZeroPayloads;
    const void** syntheticArrays;
} DonorLayoutValidation;

static void noteSyntheticArray(DonorLayoutValidation* layout, GMLArray* arr) {
    if (arr != nullptr) arrput(layout->syntheticArrays, (const void*) arr);
}

static bool modernArrayValue(RValue value, GMLArray** out) {
    if (value.type != RVALUE_ARRAY || value.array == nullptr || value.array->type != GML_MODERN_ARRAY) return false;
    *out = value.array;
    return true;
}

static bool strictInt32Value(RValue value, int32_t* out) {
    if (value.type != RVALUE_INT32) return false;
    *out = value.int32;
    return true;
}

static bool numericGridIdValue(RValue value, int32_t* out) {
    if (strictInt32Value(value, out)) return true;
    if (value.type != RVALUE_REAL) return false;
    if (value.real < 0 || value.real > (GMLReal) INT32_MAX) return false;
    int32_t gridId = (int32_t) value.real;
    if ((GMLReal) gridId != value.real) return false;
    *out = gridId;
    return true;
}

static bool structFindSelfVar(Instance* inst, int32_t varId, RValue* out) {
    if (inst == nullptr || inst->selfVars.entries == nullptr) return false;
    for (uint32_t slotIndex = 0; slotIndex < inst->selfVars.capacity; slotIndex++) {
        const IntRValueEntry* entry = &inst->selfVars.entries[slotIndex];
        if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY && entry->key == varId) {
            *out = entry->value;
            return true;
        }
    }
    return false;
}

static bool nonZeroGridPayload(RValue value) {
    switch (value.type) {
        case RVALUE_STRING:
            return value.string != nullptr && value.string[0] != '\0';
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
            return value.int32 != 0;
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
            return value.int64 != 0;
#endif
        case RVALUE_REAL:
            return value.real != 0;
        case RVALUE_ARRAY:
        case RVALUE_METHOD:
        case RVALUE_STRUCT:
            return true;
        default:
            return false;
    }
}

// Direct layout oracle for the synthetic donor root. This deliberately does
// not infer health from a generic graph walk alone: a walk that serializes the
// containers but omits donor payloads must fail here.
static void validateDonorLayout(RValue root, int32_t dsPlayerInfoVarId, DonorLayoutValidation* layout) {
    memset(layout, 0, sizeof(*layout));
    layout->dsPlayerInfoGridId = -1;
    layout->dsPlayerInfoInstanceId = -1;
    layout->dsPlayerInfoObjectIndex = -1;
    layout->globalDsPlayerInfoGridId = -1;
    layout->playerInfoGridSlot = -1;

    bool rootShape = root.type == RVALUE_ARRAY && root.array != nullptr && root.array->type == GML_MODERN_ARRAY;
    CHECK_TRUE(rootShape, "donor root is not a modern array");
    if (!rootShape) return;
    GMLArray* rootArr = root.array;
    noteSyntheticArray(layout, rootArr);

    bool exactRootLength = rootArr->modern.length == 5;
    CHECK_TRUE(exactRootLength, "donor root length is not exactly 5");
    if (!exactRootLength) return;

    GMLArray* instances = nullptr;
    GMLArray* structs = nullptr;
    GMLArray* statics = nullptr;
    GMLArray* grids = nullptr;
    bool rootTypes =
        rootArr->modern.data[0].type == RVALUE_STRUCT && rootArr->modern.data[0].structInst != nullptr &&
        modernArrayValue(rootArr->modern.data[1], &instances) &&
        modernArrayValue(rootArr->modern.data[2], &structs) &&
        modernArrayValue(rootArr->modern.data[3], &statics) &&
        modernArrayValue(rootArr->modern.data[4], &grids);
    CHECK_TRUE(rootTypes, "donor root element types are not [struct,array,array,array,array]");
    if (!rootTypes) return;

    Instance* globalScope = rootArr->modern.data[0].structInst;
    noteSyntheticArray(layout, instances);
    noteSyntheticArray(layout, structs);
    noteSyntheticArray(layout, statics);
    noteSyntheticArray(layout, grids);
    CHECK_TRUE(globalScope->selfVars.count > 0, "global scope struct carries zero self variables");

    // Donor VARI evidence: ds_player_info is an obj_inventory self variable
    // (instanceType -1), not a global-scope variable. If a global-scope alias
    // ever appears, it must agree with the same grid id; the authoritative
    // donor reference below is the unique live instance entry carrying varID.
    RValue globalDsPlayerInfo = {0};
    if (structFindSelfVar(globalScope, dsPlayerInfoVarId, &globalDsPlayerInfo)) {
        layout->globalDsPlayerInfoPresent = true;
        if (!numericGridIdValue(globalDsPlayerInfo, &layout->globalDsPlayerInfoGridId)) {
            CHECK_TRUE(false, "global-scope ds_player_info alias is not an integral grid id");
        }
    }

    layout->instanceCount = instances->modern.length;
    CHECK_TRUE(layout->instanceCount > 0, "root[1] instance list is empty");
    repeat(instances->modern.length, instanceIndex) {
        GMLArray* entry = nullptr;
        if (!modernArrayValue(instances->modern.data[instanceIndex], &entry)) {
            CHECK_TRUE(false, "root[1] instance entry is not a modern array");
            continue;
        }
        noteSyntheticArray(layout, entry);

        bool hasHeader = entry->modern.length >= 3;
        CHECK_TRUE(hasHeader, "instance entry shorter than the 3 scalar header");
        if (!hasHeader) continue;
        int32_t instanceId = 0;
        int32_t objectIndex = 0;
        int32_t varCount = 0;
        bool headerTypes =
            strictInt32Value(entry->modern.data[0], &instanceId) &&
            strictInt32Value(entry->modern.data[1], &objectIndex) &&
            strictInt32Value(entry->modern.data[2], &varCount);
        CHECK_TRUE(headerTypes, "instance entry header is not exactly three int32 scalars");
        if (!headerTypes) continue;
        CHECK_TRUE(varCount >= 0, "instance entry declares a negative self-var count");
        if (varCount > 0) layout->totalSelfVarPairs += varCount;

        int64_t expectedLength = varCount >= 0 ? 3 + 2 * (int64_t) varCount : -1;
        bool exactEntryLength = varCount >= 0 && (int64_t) entry->modern.length == expectedLength;
        CHECK_TRUE(exactEntryLength, "instance entry length != 3 + 2*selfVarCount");
        int32_t availablePairs = (entry->modern.length - 3) / 2;
        int32_t pairsToInspect = exactEntryLength ? varCount : availablePairs;
        if (pairsToInspect > availablePairs) pairsToInspect = availablePairs;

        bool havePreviousKey = false;
        int32_t previousKey = 0;
        repeat(pairsToInspect, pairIndex) {
            int32_t keyOffset = 3 + 2 * pairIndex;
            int32_t key = 0;
            if (!strictInt32Value(entry->modern.data[keyOffset], &key)) {
                CHECK_TRUE(false, "instance self-var key is not int32");
                continue;
            }
            if (havePreviousKey) {
                CHECK_TRUE(key > previousKey, "instance self-var keys are not strictly sorted/unique");
            }
            previousKey = key;
            havePreviousKey = true;

            if (key == dsPlayerInfoVarId) {
                layout->dsPlayerInfoOccurrences++;
                int32_t gridId = -1;
                if (!numericGridIdValue(entry->modern.data[keyOffset + 1], &gridId)) {
                    CHECK_TRUE(false, "ds_player_info value is not an integral grid id");
                } else if (layout->dsPlayerInfoOccurrences == 1) {
                    layout->dsPlayerInfoGridId = gridId;
                    layout->dsPlayerInfoInstanceId = instanceId;
                    layout->dsPlayerInfoObjectIndex = objectIndex;
                }
            }
        }
    }
    CHECK_TRUE(layout->totalSelfVarPairs > 0, "root[1] instance list carries zero self-var pairs");

    repeat(structs->modern.length, structIndex) {
        RValue value = structs->modern.data[structIndex];
        CHECK_TRUE(value.type == RVALUE_STRUCT && value.structInst != nullptr,
            "root[2] struct registry entry is not a struct reference");
    }

    layout->staticPairCount = statics->modern.length;
    bool havePreviousStaticCodeIndex = false;
    int32_t previousStaticCodeIndex = 0;
    repeat(statics->modern.length, staticIndex) {
        GMLArray* pair = nullptr;
        if (!modernArrayValue(statics->modern.data[staticIndex], &pair)) {
            CHECK_TRUE(false, "root[3] static entry is not a pair array");
            continue;
        }
        noteSyntheticArray(layout, pair);
        CHECK_TRUE(pair->modern.length == 2, "root[3] static pair length is not 2");
        if (pair->modern.length < 2) continue;
        int32_t codeIndex = 0;
        bool pairTypes = strictInt32Value(pair->modern.data[0], &codeIndex) &&
            pair->modern.data[1].type == RVALUE_STRUCT && pair->modern.data[1].structInst != nullptr;
        CHECK_TRUE(pairTypes, "root[3] static pair is not [int32 codeIndex,struct]");
        if (!pairTypes) continue;
        if (havePreviousStaticCodeIndex) {
            CHECK_TRUE(codeIndex > previousStaticCodeIndex, "root[3] static code indexes are not sorted/unique");
        }
        previousStaticCodeIndex = codeIndex;
        havePreviousStaticCodeIndex = true;
    }

    layout->gridSlotCount = grids->modern.length;
    CHECK_TRUE(layout->gridSlotCount > 0, "root[4] ds_grid pool is empty");
    repeat(grids->modern.length, gridIndex) {
        GMLArray* grid = nullptr;
        if (!modernArrayValue(grids->modern.data[gridIndex], &grid)) {
            CHECK_TRUE(false, "root[4] grid entry is not a modern array");
            continue;
        }
        noteSyntheticArray(layout, grid);
        bool hasGridHeader = grid->modern.length >= 4;
        CHECK_TRUE(hasGridHeader, "grid entry shorter than the 4 scalar header");
        if (!hasGridHeader) continue;

        int32_t slotId = 0;
        int32_t width = 0;
        int32_t height = 0;
        int32_t freedFlag = 0;
        bool gridHeaderTypes =
            strictInt32Value(grid->modern.data[0], &slotId) &&
            strictInt32Value(grid->modern.data[1], &width) &&
            strictInt32Value(grid->modern.data[2], &height) &&
            strictInt32Value(grid->modern.data[3], &freedFlag);
        CHECK_TRUE(gridHeaderTypes, "grid entry header is not exactly four int32 scalars");
        if (!gridHeaderTypes) continue;
        CHECK_TRUE(slotId == gridIndex, "grid entry slot id does not match its pool index");
        CHECK_TRUE(width >= 0 && height >= 0, "grid entry has negative dimensions");
        CHECK_TRUE(freedFlag == 0 || freedFlag == 1, "grid entry freed flag is not boolean 0/1");
        if (width < 0 || height < 0) continue;

        int64_t expectedGridLength = 4 + (int64_t) width * (int64_t) height;
        CHECK_TRUE((int64_t) grid->modern.length == expectedGridLength,
            "grid entry length != 4 + width*height");
        if (grid->modern.length > 4) {
            CHECK_TRUE(grid->modern.data != nullptr, "grid entry has payload length but no backing data");
        }
        if (freedFlag == 0) layout->liveGridCount++;

        if (grid->modern.length > 4 && grid->modern.data != nullptr) {
            int32_t definedPayloads = 0;
            int32_t nonZeroPayloads = 0;
            for (int32_t cellIndex = 4; cellIndex < grid->modern.length; cellIndex++) {
                RValue cell = grid->modern.data[cellIndex];
                if (cell.type != RVALUE_UNDEFINED) definedPayloads++;
                if (nonZeroGridPayload(cell)) nonZeroPayloads++;
            }
            if (freedFlag == 0 && width == 23 && height == 4) {
                if (layout->playerInfoGridSlot >= 0) {
                    CHECK_TRUE(false, "duplicate live 23x4 grids in ds_grid pool");
                } else {
                    layout->playerInfoGridSlot = slotId;
                    layout->playerInfoPayloadSlots = grid->modern.length - 4;
                    layout->playerInfoDefinedPayloads = definedPayloads;
                    layout->playerInfoNonZeroPayloads = nonZeroPayloads;
                }
            }
        }
    }

    CHECK_TRUE(layout->liveGridCount > 0, "decoded donor graph contains zero live grids");
    CHECK_TRUE(layout->playerInfoGridSlot >= 0, "ds_player_info 23x4 live grid missing from decoded donor slice");
    CHECK_TRUE(layout->playerInfoPayloadSlots == 23 * 4,
        "ds_player_info payload slot count is not width*height");
    CHECK_TRUE(layout->playerInfoDefinedPayloads > 0,
        "ds_player_info payload cells are all undefined");
    CHECK_TRUE(layout->playerInfoNonZeroPayloads > 0,
        "ds_player_info payload cells are all zero/undefined");
    CHECK_TRUE(layout->dsPlayerInfoOccurrences == 1,
        "ds_player_info varID does not occur exactly once across live instance self-vars");
    CHECK_TRUE(layout->dsPlayerInfoGridId >= 0,
        "ds_player_info grid id was not recovered from instance self-vars");
    if (layout->dsPlayerInfoOccurrences == 1 && layout->dsPlayerInfoGridId >= 0 && layout->playerInfoGridSlot >= 0) {
        CHECK_TRUE(layout->dsPlayerInfoGridId == layout->playerInfoGridSlot,
            "ds_player_info grid id does not identify the live 23x4 grid");
    }
    if (layout->globalDsPlayerInfoPresent && layout->globalDsPlayerInfoGridId >= 0 && layout->playerInfoGridSlot >= 0) {
        CHECK_TRUE(layout->globalDsPlayerInfoGridId == layout->playerInfoGridSlot,
            "global-scope ds_player_info alias disagrees with the live 23x4 grid");
    }
}

static void removeSaveFolder(const char* path) {
    // The save folder is a test-owned mkdtemp directory one level deep.
    char child[4096];
    const char* leaves[] = { "save.vs", "save_backup_1.vs", "settings.vs", "settings.vslocal" };
    repeat(4, i) {
        snprintf(child, sizeof(child), "%s/%s", path, leaves[i]);
        unlink(child);
    }
    rmdir(path);
}

int main(void) {
    // Harness pre-flight: every baked path must resolve inside the Annotated
    // superproject layout (engine submodule + donor + corpus).
    CHECK_TRUE(fileExists(SPIKE_ENGINE_BIN), "spike-enabled engine binary missing — build the butterscotch target in this spike build tree first");
    CHECK_TRUE(fileExists(SPIKE_INPUTS), "mid-battle input recording missing");
    CHECK_TRUE(fileExists(SPIKE_TIMELOG), "mid-battle time log missing");
    char dataWinPath[4096];
    snprintf(dataWinPath, sizeof(dataWinPath), "%s/data.win", SPIKE_DONOR_DIR);
    CHECK_TRUE(fileExists(dataWinPath), "donor data.win missing");
    int32_t dsPlayerInfoVarId = -1;
    int32_t dsPlayerInfoInstanceType = 0;
    bool dsPlayerInfoResolved = fileExists(dataWinPath) &&
        resolveDsPlayerInfoVarId(dataWinPath, &dsPlayerInfoVarId, &dsPlayerInfoInstanceType);
    CHECK_TRUE(dsPlayerInfoResolved, "failed to resolve exactly one ds_player_info VARI entry in donor data.win");
    if (dsPlayerInfoResolved) {
        CHECK_TRUE(dsPlayerInfoInstanceType == -1,
            "ds_player_info VARI entry is not the expected obj_inventory self variable");
        fprintf(stderr, "donor VARI: ds_player_info varID=%d instanceType=%d\n",
            dsPlayerInfoVarId, dsPlayerInfoInstanceType);
    }
    if (failures > 0) {
        fprintf(stderr, "spike_donor_slice: %d harness pre-flight failure(s)\n", failures);
        return 1;
    }

    // Corpus pre-flight through the real v2 playback parser: the route must
    // carry at least the capture frame count, otherwise an early playback
    // exhaustion — not the graph walk — would explain a missing dump.
    InputRecording* inputs = InputRecording_tryCreatePlayer(SPIKE_INPUTS, nullptr);
    CHECK_TRUE(inputs != nullptr, "mid-battle input recording failed strict v2 parse");
    if (inputs != nullptr) {
        CHECK_TRUE(inputs->playbackFrameCount >= SPIKE_DUMP_FRAME,
            "mid-battle input recording shorter than the capture frame");
        fprintf(stderr, "corpus input recording: %d playback frames\n", inputs->playbackFrameCount);
        InputRecording_free(inputs);
    }

    // Fresh output state: a stale dump from an earlier run must never be
    // mistaken for this run's product. Create the whole gitignored output tree
    // recursively and fail before spawning if even that harness precondition is broken.
    bool outputDirReady = false;
    {
        char outDir[4096];
        snprintf(outDir, sizeof(outDir), "%s", SPIKE_DUMP_PATH);
        char* lastSlash = strrchr(outDir, '/');
        if (lastSlash != nullptr) {
            *lastSlash = '\0';
            outputDirReady = mkdirRecursive(outDir, 0755);
        }
    }
    CHECK_TRUE(outputDirReady, "failed to recursively create spike output directory");
    if (!outputDirReady) return 1;
    unlink(SPIKE_DUMP_PATH);
    char saveFolderTemplate[] = "/tmp/spike-donor-save-XXXXXX";
    char* saveFolder = mkdtemp(saveFolderTemplate);
    CHECK_TRUE(saveFolder != nullptr, "mkdtemp for save folder failed");
    if (saveFolder == nullptr) return 1;

    int exitCode = spawnEngineDump(saveFolder);
    CHECK_TRUE(exitCode == 0, "engine child did not exit cleanly");
    CHECK_TRUE(!logContains(SPIKE_RUN_LOG, "hiding bundle file"),
               "spike donor run hid bundle files the game reads - the "
               "--bundle-include-file positive-list splice is missing or incomplete");
    fprintf(stderr, "engine child exit code: %d\n", exitCode);
    removeSaveFolder(saveFolder);

    CHECK_TRUE(fileExists(SPIKE_DUMP_PATH), "spike graph dump missing after engine run (encode failure is M0 stop evidence)");
    if (!fileExists(SPIKE_DUMP_PATH)) {
        fprintf(stderr, "spike_donor_slice: no dump — see run log '%s'\n", SPIKE_RUN_LOG);
        fprintf(stderr, "spike_donor_slice: %d failure(s)\n", failures);
        return 1;
    }

    size_t dumpLength = 0;
    uint8_t* dumpBytes = readWholeFile(SPIKE_DUMP_PATH, &dumpLength);
    CHECK_TRUE(dumpBytes != nullptr && dumpLength > 16, "spike graph dump unreadable or truncated");
    if (dumpBytes == nullptr) {
        fprintf(stderr, "spike_donor_slice: %d failure(s)\n", failures);
        return 1;
    }
    fprintf(stderr, "donor slice dump: %zu bytes\n", dumpLength);

    RValue* decoded = spike_graph_decode(dumpBytes, dumpLength);
    CHECK_TRUE(decoded != nullptr, "spike_graph_decode rejected the donor dump");
    if (decoded == nullptr) {
        free(dumpBytes);
        fprintf(stderr, "spike_donor_slice: %d failure(s)\n", failures);
        return 1;
    }

    // Re-encode byte equality: the canonical encoding must be a fixed point
    // across decode. This subsumes digest equality by construction but both
    // are asserted explicitly because the brief names them separately.
    size_t reencodeLength = 0;
    uint8_t* reencoded = spike_graph_encode(decoded, nullptr, &reencodeLength);
    CHECK_TRUE(reencoded != nullptr, "re-encode of the decoded donor graph failed");
    if (reencoded != nullptr) {
        CHECK_TRUE(reencodeLength == dumpLength, "re-encode length differs from dump length");
        if (reencodeLength == dumpLength) {
            CHECK_TRUE(memcmp(reencoded, dumpBytes, dumpLength) == 0, "re-encode bytes differ from dump bytes");
        }
    }

    // Digest parity across two independent decode round-trips.
    uint64_t digestFirst = spike_graph_digest(decoded);
    CHECK_TRUE(digestFirst != 0, "digest of decoded donor graph is zero");
    uint64_t digestSecond = 0;
    if (reencoded != nullptr) {
        RValue* decodedCopy = spike_graph_decode(reencoded, reencodeLength);
        CHECK_TRUE(decodedCopy != nullptr, "second decode of re-encoded bytes failed");
        if (decodedCopy != nullptr) {
            digestSecond = spike_graph_digest(decodedCopy);
            spike_graph_free(decodedCopy);
        }
    }
    CHECK_TRUE(digestFirst == digestSecond && digestFirst != 0, "digest parity failure across round-trips");

    // Engine-logged dump-line cross-check: parse the full line, not just the
    // digest fragment, so an off-by-one f995/f997 dump cannot pass with a
    // coincidentally well-formed digest field.
    {
        size_t logLength = 0;
        uint8_t* logBytes = readWholeFile(SPIKE_RUN_LOG, &logLength);
        CHECK_TRUE(logBytes != nullptr, "engine run log unreadable");
        if (logBytes != nullptr) {
            char* line = strstr((char*) logBytes, "SpikeGraph: donor slice dump frame=");
            CHECK_TRUE(line != nullptr, "engine run log has no full donor slice dump line");
            if (line != nullptr) {
                int loggedFrame = 0;
                size_t loggedBytesCount = 0;
                unsigned long long engineDigest = 0;
                char loggedPath[4096] = {0};
                int consumed = 0;
                int fields = sscanf(line,
                    "SpikeGraph: donor slice dump frame=%d bytes=%zu digest=0x%llx path=%4095s%n",
                    &loggedFrame, &loggedBytesCount, &engineDigest, loggedPath, &consumed);
                CHECK_TRUE(fields == 4, "engine donor slice dump line does not parse as frame/bytes/digest/path");
                if (fields == 4) {
                    char lineEnd = line[consumed];
                    CHECK_TRUE(lineEnd == '\n' || lineEnd == '\r' || lineEnd == '\0',
                        "engine donor slice dump line has trailing unparsed content");
                    CHECK_TRUE(loggedFrame == SPIKE_DUMP_FRAME,
                        "engine donor slice dump line frame is not exactly 996");
                    CHECK_TRUE(loggedBytesCount == dumpLength,
                        "engine donor slice dump line byte count differs from dump file");
                    CHECK_TRUE(engineDigest == (unsigned long long) digestFirst,
                        "engine-logged live digest differs from decoded digest");
                    CHECK_TRUE(strcmp(loggedPath, SPIKE_DUMP_PATH) == 0,
                        "engine donor slice dump line path differs from requested dump path");
                    fprintf(stderr, "engine dump line: frame=%d bytes=%zu digest=0x%016llx decoded=0x%016llx\n",
                        loggedFrame, loggedBytesCount, engineDigest, (unsigned long long) digestFirst);
                }
            }
            free(logBytes);
        }
    }

    // Direct layout validation happens before the generic graph walk so the
    // walk can classify arrays as donor-owned vs synthetic container arrays.
    DonorLayoutValidation layout;
    validateDonorLayout(*decoded, dsPlayerInfoVarId, &layout);
    int32_t syntheticLayoutArrayCount = 5 + layout.instanceCount + layout.staticPairCount + layout.gridSlotCount;
    CHECK_TRUE((int32_t) arrlen(layout.syntheticArrays) == syntheticLayoutArrayCount,
        "synthetic container array count does not match the donor root layout");

    // Refcount validity: every object reachable in the decoded graph must hold
    // a positive reconstructed refcount.
    GraphWalkStats stats = {0};
    stats.syntheticArrays = layout.syntheticArrays;
    walkValue(*decoded, &stats);
    CHECK_TRUE(stats.nonPositiveRefcounts == 0, "decoded donor graph has non-positive reconstructed refcounts");

    // Non-zero coverage: a hollow walk cannot pass. Array coverage excludes
    // the synthetic root/container arrays; only arrays reachable as donor
    // payload count here. Structs include the global scope instance at minimum;
    // methods arrive through BC17 script-function values stored in global scope.
    fprintf(stderr, "decoded donor graph: %d arrays (%d donor-owned, %d synthetic-layout), %d structs, %d methods\n",
        stats.arrayCount, stats.donorArrayCount, syntheticLayoutArrayCount, stats.structCount, stats.methodCount);
    CHECK_TRUE(stats.donorArrayCount > 0,
        "decoded donor graph contains zero donor-owned arrays after excluding synthetic containers");
    CHECK_TRUE(stats.structCount > 0, "decoded donor graph contains zero structs");
    CHECK_TRUE(stats.methodCount > 0, "decoded donor graph contains zero methods");
    fprintf(stderr,
        "donor layout: instances=%d selfVarPairs=%d grids=%d/%d live statics=%d ds_player_info instance=%d object=%d grid=%d payloadNonZero=%d/%d\n",
        layout.instanceCount, layout.totalSelfVarPairs, layout.gridSlotCount, layout.liveGridCount,
        layout.staticPairCount, layout.dsPlayerInfoInstanceId, layout.dsPlayerInfoObjectIndex,
        layout.dsPlayerInfoGridId, layout.playerInfoNonZeroPayloads, layout.playerInfoPayloadSlots);

    arrfree(stats.seen);
    arrfree(layout.syntheticArrays);

    spike_graph_free(decoded);
    free(reencoded);
    free(dumpBytes);

    if (failures == 0) {
        fprintf(stderr, "spike_donor_slice: PASS\n");
        return 0;
    }
    fprintf(stderr, "spike_donor_slice: %d failure(s)\n", failures);
    return 1;
}
