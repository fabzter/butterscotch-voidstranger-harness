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

#define SPIKE_ITERATIONS 10000
#define SPIKE_CHECKPOINT 1000

static void checkTeardownResultClean(const SpikeLifecycleTeardownResult* result, int32_t iteration) {
    if (result->arraysLeaked != 0 || result->methodsLeaked != 0 || result->leakedRefcountSum != 0) {
        fprintf(stderr,
            "FAIL iteration %d: teardown leaked objects: arraysLeaked=%d methodsLeaked=%d leakedRefcountSum=%lld\n",
            iteration, result->arraysLeaked, result->methodsLeaked, (long long) result->leakedRefcountSum);
        failures++;
    }
}

int main(void) {
    // Force stdio lazy allocations (stdout buffer, interceptor state) BEFORE
    // the allocation baseline is taken. The alloc-delta probe is process-wide
    // and exact; one-time libc/ASan lazy allocations must not pollute it.
    printf("spike lifecycle 10k harness: warming up\n");
    fflush(stdout);

    // Warmup iteration: absorbs any remaining one-time lazy allocation inside
    // install/teardown (first-use allocator size-class state, stb_ds backing
    // growth patterns, engine logging paths). The warmup teardown must still
    // be object-leak clean; only the byte baseline is deferred.
    {
    SpikeLifecycleWorld* warmup = spike_lifecycle_install();
    SpikeLifecycleTeardownResult warmupResult = {0};
    spike_lifecycle_teardown(warmup, &warmupResult);
    checkTeardownResultClean(&warmupResult, 0);
    }

    const uint64_t allocBaseline = spike_lifecycle_probe_alloc_bytes();

    int64_t refcountSignature = 0;
    int32_t arraySignature = 0;
    int32_t methodSignature = 0;
    int32_t structSignature = 0;
    bool signatureTaken = false;
    int64_t maxAllocDeltaMagnitude = 0;

    for (int32_t iteration = 1; SPIKE_ITERATIONS >= iteration; iteration++) {
        SpikeLifecycleWorld* world = spike_lifecycle_install();

        SpikeLifecyclePopulationStats stats = {0};
        spike_lifecycle_population_stats(world, &stats);
        if (!signatureTaken) {
            refcountSignature = stats.refcountSum;
            arraySignature = stats.arrayCount;
            methodSignature = stats.methodCount;
            structSignature = stats.structCount;
            signatureTaken = true;
        } else if (iteration % SPIKE_CHECKPOINT == 0 || iteration == SPIKE_ITERATIONS) {
            CHECK_TRUE(stats.refcountSum == refcountSignature, "post-install refcount sum is stable across iterations (refcount-delta 0)");
            CHECK_TRUE(stats.arrayCount == arraySignature, "post-install array count is stable across iterations");
            CHECK_TRUE(stats.methodCount == methodSignature, "post-install method count is stable across iterations");
            CHECK_TRUE(stats.structCount == structSignature, "post-install struct count is stable across iterations");
        }

        SpikeLifecycleTeardownResult result = {0};
        spike_lifecycle_teardown(world, &result);
        checkTeardownResultClean(&result, iteration);

        if (iteration % SPIKE_CHECKPOINT == 0 || iteration == SPIKE_ITERATIONS) {
            uint64_t allocNow = spike_lifecycle_probe_alloc_bytes();
            int64_t delta = (int64_t) allocNow - (int64_t) allocBaseline;
            if (delta < 0) delta = -delta;
            if (delta > maxAllocDeltaMagnitude) maxAllocDeltaMagnitude = delta;
            if (allocNow != allocBaseline) {
                fprintf(stderr,
                    "FAIL iteration %d: live-allocation delta is %lld bytes, expected 0\n",
                    iteration, (long long) ((int64_t) allocNow - (int64_t) allocBaseline));
                failures++;
            }
        }
    }

    if (failures == 0) {
        printf("%d iterations, alloc-delta 0, refcount-delta 0\n", SPIKE_ITERATIONS);
        printf("spike_lifecycle_10k: PASS\n");
        return 0;
    }
    fprintf(stderr, "spike_lifecycle_10k: FAIL (%d failures, max alloc delta magnitude %lld bytes)\n",
        failures, (long long) maxAllocDeltaMagnitude);
    return 1;
}
