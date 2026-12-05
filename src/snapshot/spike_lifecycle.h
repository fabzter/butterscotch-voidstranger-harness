#ifndef _BS_SPIKE_LIFECYCLE_H_
#define _BS_SPIKE_LIFECYCLE_H_

#include <stdint.h>

// Phase-0 rank-2 spike: prove that semantic teardown/install of a runner-shaped
// state population can repeat indefinitely without leaks, dangling refs,
// static-table loss, or double-free. This is spike infrastructure, not the
// final snapshot implementation: it proves the lifecycle primitives on REAL
// engine types before Phase 1 wires them into a live Runner.
//
// The population is synthetic but REAL-typed: engine Instance/GMLArray/
// GMLMethod/RValue/DsGrid/GmlBuffer/MpGrid/ds-pool/stb_ds containers plus real
// VMContext static-table/exception fields. It includes pure array cycles
// (a[0]=a), cross-array cycles, struct cycles through the registry, shared
// arrays/methods/structs across heterogeneous containers, static structs with
// staticParent chains, saved persistent-room instances, INI state, open file
// entries, file-find results and a spatial grid.
//
// Teardown implements the cleanupState ordering lesson (physics -> VM refs ->
// instances -> object lists -> saved rooms -> particles/emitters -> ds pools ->
// call-later -> structs -> maps/layers -> mp grids -> async -> INI ->
// files/file-find -> spatial grid) and repairs the three known engine
// lifecycle gaps:
//   1. gmlBufferPool memory is freed (runner.c cleanupState never frees it).
//   2. exception/parkedException are nulled after free (vm.c VM_reset frees
//      without nulling; a repeated teardown would double-free).
//   3. pure array cycles are collected by clearing array elements BEFORE the
//      final decRef, so cyclic strong edges are dropped while pin refs still
//      keep every object alive; see spike_lifecycle.c for the full protocol.

typedef struct SpikeLifecycleWorld SpikeLifecycleWorld;

// Teardown outcome. Freed counts are census objects whose destruction was
// positively confirmed; leaked counts are census objects that still had
// non-pin strong refs at the final decRef point (their memory is abandoned,
// exactly what leaks(1) and the alloc-delta probe independently observe).
typedef struct {
    int32_t arraysFreed;
    int32_t methodsFreed;
    int32_t structsFreed;
    int32_t arraysLeaked;
    int32_t methodsLeaked;
    int64_t leakedRefcountSum; // sum of refCounts over leaked arrays+methods
} SpikeLifecycleTeardownResult;

// Post-install population signature. Deterministic across iterations for a
// correct install; refcountSum covers census arrays + census methods +
// registry structs.
typedef struct {
    int32_t arrayCount;
    int32_t methodCount;
    int32_t structCount;
    int32_t instanceCount;
    int64_t refcountSum;
} SpikeLifecyclePopulationStats;

// Builds the full synthetic-but-real-typed population. Every refcounted array
// and method is registered in the world census at creation time.
SpikeLifecycleWorld* spike_lifecycle_install(void);

// Reads the post-install population signature for cross-iteration drift checks.
void spike_lifecycle_population_stats(const SpikeLifecycleWorld* world, SpikeLifecyclePopulationStats* out);

// Full ordered teardown. Frees the world itself. Always fills *out (leak
// counts are nonzero exactly when teardown failed to collect objects, e.g.
// when the array-cycle element walk is tampered out).
void spike_lifecycle_teardown(SpikeLifecycleWorld* world, SpikeLifecycleTeardownResult* out);

// Process-wide live-allocation probe in bytes. ASan build: ASan allocator's
// current allocated bytes. Plain macOS build: malloc default-zone in-use
// bytes. Both are exact live counters (not high-water marks): the delta
// across a balanced install/teardown iteration is zero. See spike_lifecycle.c
// for the platform notes that justify these choices.
uint64_t spike_lifecycle_probe_alloc_bytes(void);

#endif /* _BS_SPIKE_LIFECYCLE_H_ */
