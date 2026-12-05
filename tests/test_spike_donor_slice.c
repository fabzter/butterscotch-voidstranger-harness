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
    int32_t arrayCount;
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

// The dump layout contract mirrored from the engine walk (loop.c):
// root[4] is the ds_grid pool array; each element is
// [slotId, width, height, freedFlag, cell0, cell1, ...] in row-major order.
static void countGrids(RValue root, int32_t* outGridCount, int32_t* outLiveGridCount, bool* outFound23x4) {
    *outGridCount = 0;
    *outLiveGridCount = 0;
    *outFound23x4 = false;
    if (root.type != RVALUE_ARRAY || root.array == nullptr) return;
    GMLArray* rootArr = root.array;
    if (rootArr->type != GML_MODERN_ARRAY || rootArr->modern.length < 5) return;
    RValue gridsValue = rootArr->modern.data[4];
    if (gridsValue.type != RVALUE_ARRAY || gridsValue.array == nullptr) return;
    GMLArray* grids = gridsValue.array;
    if (grids->type != GML_MODERN_ARRAY) return;
    repeat(grids->modern.length, index) {
        RValue element = grids->modern.data[index];
        if (element.type != RVALUE_ARRAY || element.array == nullptr) continue;
        GMLArray* grid = element.array;
        if (grid->type != GML_MODERN_ARRAY || grid->modern.length < 4) continue;
        (*outGridCount)++;
        RValue widthValue = grid->modern.data[1];
        RValue heightValue = grid->modern.data[2];
        RValue freedValue = grid->modern.data[3];
        int32_t width = widthValue.type == RVALUE_INT32 ? widthValue.int32 : (int32_t) widthValue.real;
        int32_t height = heightValue.type == RVALUE_INT32 ? heightValue.int32 : (int32_t) heightValue.real;
        bool freed = freedValue.type == RVALUE_INT32 ? freedValue.int32 != 0 : freedValue.real != 0.0;
        if (!freed) {
            (*outLiveGridCount)++;
            if (width == 23 && height == 4) *outFound23x4 = true;
        }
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
    CHECK_TRUE(fileExists(SPIKE_ENGINE_BIN), "engine binary missing — build with tools/build_engine.sh first");
    CHECK_TRUE(fileExists(SPIKE_INPUTS), "mid-battle input recording missing");
    CHECK_TRUE(fileExists(SPIKE_TIMELOG), "mid-battle time log missing");
    {
        char dataWinPath[4096];
        snprintf(dataWinPath, sizeof(dataWinPath), "%s/data.win", SPIKE_DONOR_DIR);
        CHECK_TRUE(fileExists(dataWinPath), "donor data.win missing");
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
    // mistaken for this run's product. The output directory is created when
    // missing so a fresh checkout fails only on genuinely absent inputs.
    {
        char outDir[4096];
        snprintf(outDir, sizeof(outDir), "%s", SPIKE_DUMP_PATH);
        char* lastSlash = strrchr(outDir, '/');
        if (lastSlash != nullptr) {
            *lastSlash = '\0';
            mkdir(outDir, 0755);
        }
    }
    unlink(SPIKE_DUMP_PATH);
    char saveFolderTemplate[] = "/tmp/spike-donor-save-XXXXXX";
    char* saveFolder = mkdtemp(saveFolderTemplate);
    CHECK_TRUE(saveFolder != nullptr, "mkdtemp for save folder failed");
    if (saveFolder == nullptr) return 1;

    int exitCode = spawnEngineDump(saveFolder);
    CHECK_TRUE(exitCode == 0, "engine child did not exit cleanly");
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

    // Engine-logged digest cross-check: the live donor graph digest printed by
    // the engine must match the decoded graph digest.
    {
        size_t logLength = 0;
        uint8_t* logBytes = readWholeFile(SPIKE_RUN_LOG, &logLength);
        CHECK_TRUE(logBytes != nullptr, "engine run log unreadable");
        if (logBytes != nullptr) {
            char* needle = strstr((char*) logBytes, "digest=0x");
            CHECK_TRUE(needle != nullptr, "engine run log has no spike digest line");
            if (needle != nullptr) {
                uint64_t engineDigest = strtoull(needle + strlen("digest=0x"), nullptr, 16);
                CHECK_TRUE(engineDigest == digestFirst, "engine-logged live digest differs from decoded digest");
                fprintf(stderr, "digest parity: live=0x%016llx decoded=0x%016llx\n",
                    (unsigned long long) engineDigest, (unsigned long long) digestFirst);
            }
            free(logBytes);
        }
    }

    // Refcount validity: every object reachable in the decoded graph must hold
    // a positive reconstructed refcount.
    GraphWalkStats stats = {0};
    walkValue(*decoded, &stats);
    CHECK_TRUE(stats.nonPositiveRefcounts == 0, "decoded donor graph has non-positive reconstructed refcounts");

    // Non-zero coverage: a hollow walk cannot pass. Structs include the global
    // scope instance at minimum; methods arrive through BC17 script-function
    // values stored in global scope; arrays and grids are donor-dense.
    fprintf(stderr, "decoded donor graph: %d arrays, %d structs, %d methods\n",
        stats.arrayCount, stats.structCount, stats.methodCount);
    CHECK_TRUE(stats.arrayCount > 0, "decoded donor graph contains zero arrays");
    CHECK_TRUE(stats.structCount > 0, "decoded donor graph contains zero structs");
    CHECK_TRUE(stats.methodCount > 0, "decoded donor graph contains zero methods");

    int32_t gridCount = 0;
    int32_t liveGridCount = 0;
    bool found23x4 = false;
    countGrids(*decoded, &gridCount, &liveGridCount, &found23x4);
    fprintf(stderr, "decoded donor grids: %d slots walked, %d live, ds_player_info 23x4 %s\n",
        gridCount, liveGridCount, found23x4 ? "found" : "MISSING");
    CHECK_TRUE(gridCount > 0, "decoded donor graph contains zero grids");
    CHECK_TRUE(liveGridCount > 0, "decoded donor graph contains zero live grids");
    CHECK_TRUE(found23x4, "ds_player_info 23x4 grid missing from decoded donor slice");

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
