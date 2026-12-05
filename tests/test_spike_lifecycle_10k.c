#include "snapshot/spike_lifecycle.h"

#include "instance.h"
#include "log.h"
#include "spatial_grid.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// gml_array.c/instance.c use the engine logging facade; tests provide the
// platform sink normally supplied by the CLI backend. Same host-test seam as
// test_spike_graph.c.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

// PHYSICS_SOURCES is linked whole because instance.c calls
// PhysicsEngine_destroyBody. The fixtures never step a physics world, so the
// runner/event callbacks reachable only from live physics simulation are
// inert link-closure stubs here; nowNanos uses the real gettime.c linked by
// the target. Same host-test seam as test_spike_graph.c.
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

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

#define CHECK_INT_EQ(actual, expected, message) \
    do { \
        long long actualValue = (long long) (actual); \
        long long expectedValue = (long long) (expected); \
        if (actualValue != expectedValue) { \
            fprintf(stderr, "FAIL %s:%d: %s (actual=%lld expected=%lld)\n", \
                __FILE__, __LINE__, message, actualValue, expectedValue); \
            failures++; \
        } \
    } while (0)

#define SPIKE_ITERATIONS 10000
#define SPIKE_CHECKPOINT 1000

// Census ordinals mirror spike_lifecycle.c creation order. The tables below
// are the independent strong-edge layout from which every expected refcount is
// computed; no per-object refcount is a bare magic number. Arrays and methods
// have no implicit base ref after install drops creation refs. Registry
// structs have exactly one implicit registry ref (pinned is a sweep flag, not
// a numeric ref) plus the strong edges listed here.
typedef enum {
    ARRAY_SHARED = 0,
    ARRAY_CYCLE = 1,
    ARRAY_CROSS_A = 2,
    ARRAY_CROSS_B = 3,
    ARRAY_NESTED = 4,
    ARRAY_LEAF_ONE = 5,
    ARRAY_LEAF_TWO = 6,
    ARRAY_LEGACY = 7,
    ARRAY_STATIC = 8
} ArrayOrdinal;

typedef enum {
    METHOD_SHARED = 0,
    METHOD_UNRESOLVED = 1
} MethodOrdinal;

typedef enum {
    STRUCT_A = 0,
    STRUCT_B = 1,
    STRUCT_C = 2,
    STRUCT_GLOBAL = 3,
    STRUCT_STATIC1 = 4,
    STRUCT_STATIC2 = 5
} StructOrdinal;

typedef struct {
    int32_t target;
    const char* source;
} StrongEdge;

static const StrongEdge arrayStrongEdges[] = {
    { ARRAY_SHARED, "structA.self[11]" },
    { ARRAY_SHARED, "inst1.self[7]" },
    { ARRAY_SHARED, "globalScope.self[100]" },
    { ARRAY_SHARED, "savedInst.self[61]" },
    { ARRAY_SHARED, "dsList[0]" },
    { ARRAY_CYCLE, "cycArr[0] self-cycle" },
    { ARRAY_CYCLE, "structC.self[21]" },
    { ARRAY_CYCLE, "dsGrid[0]" },
    { ARRAY_CROSS_A, "crossB[0] cross-cycle" },
    { ARRAY_CROSS_A, "dsMap['inv']" },
    { ARRAY_CROSS_B, "crossA[0] cross-cycle" },
    { ARRAY_NESTED, "sharedArr[2]" },
    { ARRAY_NESTED, "dsStack[0]" },
    { ARRAY_LEAF_ONE, "nestedArr[0]" },
    { ARRAY_LEAF_TWO, "nestedArr[1]" },
    { ARRAY_LEGACY, "inst2.self[8]" },
    { ARRAY_LEGACY, "dsGrid[11]" },
    { ARRAY_STATIC, "staticStruct1.self[51]" },
};

static const StrongEdge methodStrongEdges[] = {
    { METHOD_SHARED, "inst1.self[9]" },
    { METHOD_SHARED, "dsQueue[0]" },
    { METHOD_SHARED, "callLater.callback" },
    { METHOD_UNRESOLVED, "structB.self[31]" },
};

static const StrongEdge structStrongEdges[] = {
    { STRUCT_A, "structB.self[32]" },
    { STRUCT_A, "dsMap['cfg']" },
    { STRUCT_B, "structA.self[12]" },
    { STRUCT_B, "dsPriority.item" },
    { STRUCT_C, "inst2.self[10]" },
    { STRUCT_GLOBAL, "globalScope.self[102]" },
};

#define EDGE_COUNT(edges) ((int32_t) (sizeof(edges) / sizeof((edges)[0])))

static int32_t countEdgesForTarget(const StrongEdge* edges, int32_t edgeCount, int32_t target) {
    int32_t count = 0;
    for (int32_t index = 0; index < edgeCount; index++) {
        if (edges[index].target == target) count++;
    }
    return count;
}

static int32_t expectedArrayRefs(int32_t ordinal) {
    return countEdgesForTarget(arrayStrongEdges, EDGE_COUNT(arrayStrongEdges), ordinal);
}

static int32_t expectedMethodRefs(int32_t ordinal) {
    return countEdgesForTarget(methodStrongEdges, EDGE_COUNT(methodStrongEdges), ordinal);
}

static int32_t expectedStructRefs(int32_t ordinal) {
    return 1 + countEdgesForTarget(structStrongEdges, EDGE_COUNT(structStrongEdges), ordinal);
}

static int32_t expectedRefcountSum(void) {
    // Every array/method strong edge contributes one ref after creation refs
    // are dropped; every one of the six registry structs contributes its
    // implicit registry ref, plus the struct strong edges above. The fixed
    // layout expands to 18 + 4 + 6 + 6 = 34.
    return EDGE_COUNT(arrayStrongEdges) + EDGE_COUNT(methodStrongEdges) +
        SPIKE_LIFECYCLE_STRUCT_POPULATION + EDGE_COUNT(structStrongEdges);
}

static void checkRefcountFact(const SpikeLifecycleRefcountFact* fact, const char* expectedName,
    uint32_t expectedIdentity, int32_t expectedRefs, const char* kind, int32_t ordinal, int32_t iteration) {
    if (fact->name == NULL || strcmp(fact->name, expectedName) != 0) {
        fprintf(stderr, "FAIL iteration %d: %s[%d] name mismatch (actual=%s expected=%s)\n",
            iteration, kind, ordinal, fact->name != NULL ? fact->name : "<null>", expectedName);
        failures++;
    }
    if (fact->identity != expectedIdentity || fact->refCount != expectedRefs) {
        fprintf(stderr, "FAIL iteration %d: %s[%d] %s fact mismatch (identity=%u expected=%u, refs=%d expected=%d)\n",
            iteration, kind, ordinal, expectedName, fact->identity, expectedIdentity, fact->refCount, expectedRefs);
        failures++;
    }
}

static void checkPopulationStats(const SpikeLifecyclePopulationStats* stats, int32_t iteration, bool expectTransfer) {
    CHECK_INT_EQ(stats->arrayCount, SPIKE_LIFECYCLE_ARRAY_POPULATION, "exact array census population");
    CHECK_INT_EQ(stats->methodCount, SPIKE_LIFECYCLE_METHOD_POPULATION, "exact method census population");
    CHECK_INT_EQ(stats->structCount, SPIKE_LIFECYCLE_STRUCT_POPULATION, "exact struct registry population");
    CHECK_INT_EQ(stats->liveInstanceCount, 3, "exact live-room instance population");
    CHECK_INT_EQ(stats->savedInstanceCount, 1, "exact saved persistent-room instance population");
    CHECK_INT_EQ(expectedRefcountSum(), 34, "strong-edge layout derives the documented refcountSum 34");
    CHECK_INT_EQ(stats->refcountSum, expectedRefcountSum(), "exact post-install refcountSum");

    static const char* arrayNames[SPIKE_LIFECYCLE_ARRAY_POPULATION] = {
        "sharedArr", "cycArr", "crossA", "crossB", "nestedArr", "leafArr1", "leafArr2", "legacyArr", "staticArr"
    };
    static const char* methodNames[SPIKE_LIFECYCLE_METHOD_POPULATION] = {
        "sharedMethod", "unresolvedMethod"
    };
    static const char* structNames[SPIKE_LIFECYCLE_STRUCT_POPULATION] = {
        "structA", "structB", "structC", "globalStruct", "staticStruct1", "staticStruct2"
    };
    static const uint32_t structIds[SPIKE_LIFECYCLE_STRUCT_POPULATION] = {
        100101, 100102, 100103, 100104, 100105, 100106
    };

    for (int32_t index = 0; index < SPIKE_LIFECYCLE_ARRAY_POPULATION; index++) {
        checkRefcountFact(&stats->arrays[index], arrayNames[index], (uint32_t) index,
            expectedArrayRefs(index), "array", index, iteration);
    }
    for (int32_t index = 0; index < SPIKE_LIFECYCLE_METHOD_POPULATION; index++) {
        checkRefcountFact(&stats->methods[index], methodNames[index], (uint32_t) index,
            expectedMethodRefs(index), "method", index, iteration);
    }
    for (int32_t index = 0; index < SPIKE_LIFECYCLE_STRUCT_POPULATION; index++) {
        checkRefcountFact(&stats->structs[index], structNames[index], structIds[index],
            expectedStructRefs(index), "struct", index, iteration);
    }

    CHECK_TRUE(stats->staticTransferUsed == expectTransfer, "static install uses prior teardown transfer after warmup");
    CHECK_INT_EQ(stats->staticTableSize, 4, "static table size");
    CHECK_INT_EQ(stats->staticEntryCount, 2, "static table entries");
    CHECK_INT_EQ(stats->staticEntryMask, 0x3, "exact static entry code-index mask");
    CHECK_INT_EQ(stats->staticInitializedCount, 3, "static initialized-bit population");
    CHECK_INT_EQ(stats->staticInitializedMask, 0xB, "exact static initialized-bit mask");
    CHECK_INT_EQ(stats->staticParentLinkCount, 1, "static parent-chain links");
    const SpikeLifecycleStaticFact* static0 = &stats->staticEntries[0];
    const SpikeLifecycleStaticFact* static1 = &stats->staticEntries[1];
    CHECK_INT_EQ(static0->codeIndex, 0, "static entry 0 code index");
    CHECK_INT_EQ(static0->instanceId, 100105, "static entry 0 semantic instanceId");
    CHECK_INT_EQ(static0->constructorCodeIndex, 0, "static entry 0 constructor provenance");
    CHECK_TRUE(static0->pinned, "static entry 0 pinned");
    CHECK_INT_EQ(static0->parentCodeIndex, -1, "static entry 0 has no parent");
    CHECK_INT_EQ(static0->parentInstanceId, 0, "static entry 0 parent instanceId empty");
    CHECK_INT_EQ(static1->codeIndex, 1, "static entry 1 code index");
    CHECK_INT_EQ(static1->instanceId, 100106, "static entry 1 semantic instanceId");
    CHECK_INT_EQ(static1->constructorCodeIndex, 1, "static entry 1 constructor provenance");
    CHECK_TRUE(static1->pinned, "static entry 1 pinned");
    CHECK_INT_EQ(static1->parentCodeIndex, 0, "static entry 1 parent code index");
    CHECK_INT_EQ(static1->parentInstanceId, 100105, "static entry 1 parent semantic instanceId");
    // Seed generation 100 increments once per install. Warmup (iteration 0)
    // observes 101; measured iteration N observes 101+N because the previous
    // teardown's transfer carried the mutated value across object destruction.
    CHECK_INT_EQ(stats->staticGeneration, 101 + iteration, "evolving static scalar survives transfer");
    CHECK_INT_EQ(stats->staticMappingMismatches, 0, "static mapping/provenance transfer mismatches");
    CHECK_INT_EQ(stats->staticParentMismatches, 0, "static parent-chain transfer mismatches");
    CHECK_INT_EQ(stats->staticInitializedMismatches, 0, "static initialized-bit transfer mismatches");
    CHECK_INT_EQ(stats->staticContentMismatches, 0, "static selfVar content transfer mismatches");
}

static void checkTeardownResultClean(const SpikeLifecycleTeardownResult* result, int32_t iteration) {
    (void) iteration;
    CHECK_INT_EQ(result->arraysFreed, SPIKE_LIFECYCLE_ARRAY_POPULATION, "positive exact arrays freed");
    CHECK_INT_EQ(result->methodsFreed, SPIKE_LIFECYCLE_METHOD_POPULATION, "positive exact methods freed");
    CHECK_INT_EQ(result->structsFreed, SPIKE_LIFECYCLE_STRUCT_POPULATION, "positive exact structs freed");
    CHECK_INT_EQ(result->arraysLeaked, 0, "array leaks");
    CHECK_INT_EQ(result->methodsLeaked, 0, "method leaks");
    CHECK_INT_EQ(result->structsLeaked, 0, "struct refcount violations before bulk-free");
    CHECK_INT_EQ(result->leakedRefcountSum, 0, "array/method leaked refcount sum");
    CHECK_INT_EQ(result->leakedStructRefcountSum, 0, "struct leaked refcount sum");
    CHECK_INT_EQ(result->staticEntriesTransferred, 2, "static entries captured for transfer");
    CHECK_INT_EQ(result->staticEntryMask, 0x3, "exact static entry mask captured for transfer");
    CHECK_INT_EQ(result->staticInitializedTransferred, 3, "static initialized bits captured for transfer");
    CHECK_INT_EQ(result->staticInitializedMask, 0xB, "exact static initialized mask captured for transfer");
    CHECK_INT_EQ(result->staticParentLinksTransferred, 1, "static parent links captured for transfer");
    CHECK_INT_EQ(result->staticUnsupportedEntries, 0, "unsupported static transfer entries");
}

int main(void) {
    // Force stdio lazy allocations (stdout buffer, interceptor state) BEFORE
    // the allocation baseline is taken. The alloc-delta probe is process-wide
    // and exact; one-time libc/ASan lazy allocations must not pollute it.
    printf("spike lifecycle 10k harness: warming up\n");
    fflush(stdout);

    SpikeLifecycleSession* session = spike_lifecycle_session_create();
    const void* vmIdentity = spike_lifecycle_session_vm_identity(session);
    CHECK_TRUE(vmIdentity != NULL, "session exposes a long-lived VM identity");

    // Warmup iteration: absorbs one-time lazy allocation inside install/
    // teardown and seeds the first real static transfer. The warmup teardown
    // must still be object-leak clean; only the byte/block baseline is deferred.
    {
        SpikeLifecycleWorld* warmup = spike_lifecycle_install(session);
        SpikeLifecyclePopulationStats warmupStats = {0};
        spike_lifecycle_population_stats(warmup, &warmupStats);
        checkPopulationStats(&warmupStats, 0, false);
        SpikeLifecycleTeardownResult warmupResult = {0};
        spike_lifecycle_teardown(warmup, &warmupResult);
        checkTeardownResultClean(&warmupResult, 0);
        CHECK_TRUE(spike_lifecycle_session_vm_identity(session) == vmIdentity,
            "VMContext allocation survives warmup teardown");
    }

    const uint64_t allocBaseline = spike_lifecycle_probe_alloc_bytes();
    const uint64_t blockBaseline = spike_lifecycle_probe_alloc_blocks();
    int64_t maxAllocDeltaMagnitude = 0;
    int64_t maxBlockDeltaMagnitude = 0;

    for (int32_t iteration = 1; SPIKE_ITERATIONS >= iteration; iteration++) {
        SpikeLifecycleWorld* world = spike_lifecycle_install(session);

        SpikeLifecyclePopulationStats stats = {0};
        spike_lifecycle_population_stats(world, &stats);
        checkPopulationStats(&stats, iteration, true);
        CHECK_TRUE(spike_lifecycle_session_vm_identity(session) == vmIdentity,
            "VMContext allocation is reused across reinstall iterations");

        SpikeLifecycleTeardownResult result = {0};
        spike_lifecycle_teardown(world, &result);
        checkTeardownResultClean(&result, iteration);

        if (iteration % SPIKE_CHECKPOINT == 0 || iteration == SPIKE_ITERATIONS) {
            uint64_t allocNow = spike_lifecycle_probe_alloc_bytes();
            uint64_t blocksNow = spike_lifecycle_probe_alloc_blocks();
            int64_t delta = (int64_t) allocNow - (int64_t) allocBaseline;
            int64_t blockDelta = (int64_t) blocksNow - (int64_t) blockBaseline;
            if (delta < 0) delta = -delta;
            if (blockDelta < 0) blockDelta = -blockDelta;
            if (delta > maxAllocDeltaMagnitude) maxAllocDeltaMagnitude = delta;
            if (blockDelta > maxBlockDeltaMagnitude) maxBlockDeltaMagnitude = blockDelta;
            if (allocNow != allocBaseline) {
                fprintf(stderr,
                    "FAIL iteration %d: live-allocation delta is %lld bytes, expected 0\n",
                    iteration, (long long) ((int64_t) allocNow - (int64_t) allocBaseline));
                failures++;
            }
            if (blocksNow != blockBaseline) {
                fprintf(stderr,
                    "FAIL iteration %d: live-allocation delta is %lld blocks, expected 0\n",
                    iteration, (long long) ((int64_t) blocksNow - (int64_t) blockBaseline));
                failures++;
            }
        }
    }

    spike_lifecycle_session_free(session);

    if (failures == 0) {
        printf("%d iterations, alloc-delta 0, block-delta 0, refcount-delta 0 (exact census), static-transfer reinstall clean\n", SPIKE_ITERATIONS);
        printf("spike_lifecycle_10k: PASS\n");
        return 0;
    }
    fprintf(stderr, "spike_lifecycle_10k: FAIL (%d failures, max alloc delta magnitude %lld bytes, max block delta magnitude %lld)\n",
        failures, (long long) maxAllocDeltaMagnitude, (long long) maxBlockDeltaMagnitude);
    return 1;
}
