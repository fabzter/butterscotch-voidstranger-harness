#ifndef _BS_SPIKE_COUNTED_ALLOC_H_
#define _BS_SPIKE_COUNTED_ALLOC_H_

#include <stddef.h>
#include <stdint.h>

// Exact counting allocator for the lifecycle spike. The test target compiles
// every workload TU with malloc/calloc/realloc/free/strdup macro-remapped to
// these wrappers (this file itself #undefs them before implementation).
// Byte accounting uses malloc_size() at BOTH ends, so allocator rounding can
// never create false drift: a block counted at allocation is uncounted with
// the exact same size at free. The counter is therefore exact by construction
// and behaves identically in ASan and plain builds, unlike allocator-level
// probes (see spike_lifecycle.c for the platform notes).

void *spike_counted_malloc(size_t size);
void *spike_counted_calloc(size_t count, size_t size);
void *spike_counted_realloc(void *ptr, size_t size);
void spike_counted_free(void *ptr);
char *spike_counted_strdup(const char *s);

// Currently live bytes/blocks across every counted allocation in the process.
int64_t spike_counted_live_bytes(void);
int64_t spike_counted_live_blocks(void);

// Allocation-attempt counters for zero-fallible-commit proofs. "Allocation
// attempt" means malloc/calloc/strdup or any realloc call, whether or not the
// system allocator ultimately reuses the same block. Free operations are not
// allocation attempts and are intentionally excluded. Reset the phase before
// the measured operation, then require zero allocation attempts during it.
void spike_counted_phase_reset(void);
uint64_t spike_counted_phase_allocation_calls(void);
uint64_t spike_counted_phase_realloc_calls(void);
#endif /* _BS_SPIKE_COUNTED_ALLOC_H_ */
