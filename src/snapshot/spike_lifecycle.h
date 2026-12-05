#ifndef _BS_SPIKE_LIFECYCLE_H_
#define _BS_SPIKE_LIFECYCLE_H_

#include <stdbool.h>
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
// REINSTALL MODEL: one SpikeLifecycleSession owns one long-lived VMContext.
// Every teardown captures an explicit static-state transfer payload before
// releasing VM-owned table memory: code-index -> static-struct semantic
// identity/provenance (instanceId, constructorCodeIndex, pinned bit,
// staticParent provenance), staticInitialized bits, and the spike population's
// static selfVar contents encoded by graph census identity rather than raw
// pointers. The next install reuses the SAME VMContext allocation, reinstalls
// that payload into fresh table storage, and compares the captured payload
// against the post-reinstall object state. A small integer static field is
// mutated once per simulated runtime generation so a deterministic reset-to-
// seed implementation cannot masquerade as a successful transfer.
//
// Teardown implements the cleanupState ordering lesson (physics -> VM refs ->
// instances -> object lists -> saved rooms -> particles/emitters -> ds pools ->
// call-later -> structs -> maps/layers -> mp grids -> async -> INI ->
// files/file-find -> spatial grid) and repairs the known engine lifecycle gaps:
//   1. gmlBufferPool memory is freed (runner.c cleanupState never frees it).
//   2. exception/parkedException are nulled after free (vm.c VM_reset frees
//      without nulling; a repeated teardown would double-free).
//   3. pure array cycles are collected by clearing array elements BEFORE the
//      final decRef, so cyclic strong edges are dropped while pin refs still
//      keep every object alive; see spike_lifecycle.c for the full protocol.
//   4. static tables are not blindly VM_reset: their semantic payload is
//      captured before teardown and explicitly reinstalled afterwards.
//
// CENSUS PROVENANCE / PHASE-0 CLAIM BOUNDARY: the array/method census is
// oracle-complete BY CONSTRUCTION because every spike creation passes through
// trackArray/trackMethod. This proves collection algebra under a complete
// census; it does NOT prove that a live runner can discover that census.
// BLOCKING PHASE-1 FOLLOW-UP: derive the array/method census from the object
// graph or a live-runner scan before production teardown relies on it.

typedef struct SpikeLifecycleSession SpikeLifecycleSession;
typedef struct SpikeLifecycleWorld SpikeLifecycleWorld;

#define SPIKE_LIFECYCLE_ARRAY_POPULATION 9
#define SPIKE_LIFECYCLE_METHOD_POPULATION 2
#define SPIKE_LIFECYCLE_STRUCT_POPULATION 6
#define SPIKE_LIFECYCLE_STATIC_TABLE_SIZE 4

// One post-install refcount fact. Array/method identities are their census
// ordinals; struct identities are semantic instanceIds. Names are stable
// spike labels intended for assertion failure output.
typedef struct {
    const char* name;
    uint32_t identity;
    int32_t refCount;
} SpikeLifecycleRefcountFact;

// Teardown outcome. Freed counts are census objects whose destruction was
// positively confirmed; leaked counts are census objects that still had
// non-pin strong refs at the final decRef point (their memory is abandoned,
// exactly what leaks(1) and the alloc-delta probe independently observe).
// Structs are bulk-freed by registry order even when their refcount is wrong,
// so struct refcount violations are reported separately instead of being
// silently absorbed by that bulk free.
typedef struct {
    int32_t arraysFreed;
    int32_t methodsFreed;
    int32_t structsFreed;
    int32_t arraysLeaked;
    int32_t methodsLeaked;
    int32_t structsLeaked;
    int64_t leakedRefcountSum; // sum of refCounts over leaked arrays+methods
    int64_t leakedStructRefcountSum; // sum of refCounts over struct violations
    int32_t staticEntriesTransferred;
    int32_t staticInitializedTransferred;
    int32_t staticParentLinksTransferred;
    int32_t staticUnsupportedEntries;
    uint32_t staticEntryMask;
    uint32_t staticInitializedMask;
} SpikeLifecycleTeardownResult;

// Exact static-table fact for one occupied code index. parentCodeIndex is -1
// when there is no parent; parentInstanceId is 0 in that case. These facts let
// the test pin the exact shape rather than merely counting non-null entries.
typedef struct {
    int32_t codeIndex;
    uint32_t instanceId;
    int32_t constructorCodeIndex;
    bool pinned;
    int32_t parentCodeIndex;
    uint32_t parentInstanceId;
} SpikeLifecycleStaticFact;

// Post-install population census and static-reinstall validation. The census
// arrays are exact for this spike population; count mismatches are failures
// before indexing. liveInstanceCount intentionally covers current-room live
// instances only; saved persistent-room instances are reported separately.
typedef struct {
    int32_t arrayCount;
    int32_t methodCount;
    int32_t structCount;
    int32_t liveInstanceCount;
    int32_t savedInstanceCount;
    int64_t refcountSum; // census arrays + census methods + registry structs
    SpikeLifecycleRefcountFact arrays[SPIKE_LIFECYCLE_ARRAY_POPULATION];
    SpikeLifecycleRefcountFact methods[SPIKE_LIFECYCLE_METHOD_POPULATION];
    SpikeLifecycleRefcountFact structs[SPIKE_LIFECYCLE_STRUCT_POPULATION];

    bool staticTransferUsed;
    int32_t staticTableSize;
    int32_t staticEntryCount;
    int32_t staticInitializedCount;
    int32_t staticParentLinkCount;
    uint32_t staticEntryMask;
    uint32_t staticInitializedMask;
    SpikeLifecycleStaticFact staticEntries[SPIKE_LIFECYCLE_STATIC_TABLE_SIZE];
    int32_t staticGeneration; // evolving int static field carried by transfer
    int32_t staticMappingMismatches;
    int32_t staticParentMismatches;
    int32_t staticInitializedMismatches;
    int32_t staticContentMismatches;
} SpikeLifecyclePopulationStats;

// Creates the long-lived VM/session owner. The VMContext allocation is reused
// by every install in the session; only its per-world table/reference payload
// is torn down and reinstalled.
SpikeLifecycleSession* spike_lifecycle_session_create(void);

// Stable identity token for the reused VMContext allocation (address-as-token;
// diagnostic only, never dereferenced through this API).
const void* spike_lifecycle_session_vm_identity(const SpikeLifecycleSession* session);

// Frees the session owner. Call only after the final world teardown.
void spike_lifecycle_session_free(SpikeLifecycleSession* session);

// Builds the full synthetic-but-real-typed population in the session's reused
// VMContext. Every refcounted array and method is registered in the world
// census at creation time. When a prior teardown exists, static state is
// reinstalled from that teardown's transfer payload.
SpikeLifecycleWorld* spike_lifecycle_install(SpikeLifecycleSession* session);

// Reads the post-install exact population census + static transfer validation.
void spike_lifecycle_population_stats(const SpikeLifecycleWorld* world, SpikeLifecyclePopulationStats* out);

// Full ordered teardown. Captures the static transfer payload into the owning
// session, then frees the world itself (but not the session's long-lived
// VMContext allocation). Always fills *out; leak/violation counts are nonzero
// exactly when teardown failed to collect objects or drained refcounts wrongly.
void spike_lifecycle_teardown(SpikeLifecycleWorld* world, SpikeLifecycleTeardownResult* out);

// Process-wide exact counting-allocation probes. BOTH builds use the same
// spike_counted_* malloc/calloc/realloc/free/strdup wrappers; there is no
// ASan-byte or malloc-zone-statistics probe here. The wrappers account with
// malloc_size() at allocation and free, so byte and block deltas across a
// balanced install/teardown iteration are both zero. See spike_lifecycle.c
// for the platform notes that justify this choice.
uint64_t spike_lifecycle_probe_alloc_bytes(void);
uint64_t spike_lifecycle_probe_alloc_blocks(void);

#endif /* _BS_SPIKE_LIFECYCLE_H_ */
